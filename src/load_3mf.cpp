// TotalThumbs - 3MF (core + production + materials extensions) incl. slicer projects:
// Bambu Studio / Orca Slicer (plates, filament colors, part extruders, modifier parts, color painting) and
// PrusaSlicer (volumes, extruder colors, MMU painting). Falls back to the package's embedded thumbnail.
#include "loaders.h"
#include "meshmodel.h"
#include "textutil.h"
#include "zip.h"
#include "xml.h"
#include "json.h"
#include "image.h"
#include <unordered_map>
#include <map>
#include <set>
#include <memory>

namespace tt {
namespace {

constexpr uint32_t kNoColor = 0xFFFFFFFFu;
constexpr size_t kMaxTris = 40000000;

inline bool num(std::string_view v, double& out) {
    const char* p = v.data();
    return parseDouble(p, p + v.size(), out);
}
inline bool toU32(std::string_view v, uint32_t& out) {
    long long x;
    const char* p = v.data();
    if (!parseInt64(p, p + v.size(), x) || x < 0 || x > 0xFFFFFFFFll) return false;
    out = (uint32_t)x;
    return true;
}

M4 parseTransform(std::string_view s) {
    double v[12];
    const char* p = s.data();
    const char* e = p + s.size();
    for (int i = 0; i < 12; i++)
        if (!parseDouble(p, e, v[i]) || !std::isfinite(v[i])) return M4();
    M4 m;
    m.m[0] = v[0]; m.m[1] = v[3]; m.m[2] = v[6]; m.m[3] = v[9];
    m.m[4] = v[1]; m.m[5] = v[4]; m.m[6] = v[7]; m.m[7] = v[10];
    m.m[8] = v[2]; m.m[9] = v[5]; m.m[10] = v[8]; m.m[11] = v[11];
    return m;
}

// Bambu "paint_color" / Prusa "mmu_segmentation": hex-encoded subdivision tree, read from the end.
// Returns the state (0 = unpainted, n = extruder n) covering the largest area of the triangle.
int paintState(std::string_view hex) {
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    int pos = (int)hex.size() - 1;
    auto nib = [&]() -> int {
        while (pos >= 0) {
            int v = hv(hex[pos--]);
            if (v >= 0) return v;
        }
        return -1;
    };
    double w[19] = {0};
    std::vector<double> stack{1.0};
    int guard = 0;
    while (!stack.empty() && ++guard < 100000) {
        double wt = stack.back();
        stack.pop_back();
        int code = nib();
        if (code < 0) break;
        int split = code & 3;
        if (split) {
            int kids = split + 1;
            for (int k = 0; k < kids; k++) stack.push_back(wt / kids);
        } else {
            int st = code >> 2;
            if (st == 3) {
                int n = nib();
                if (n < 0) break;
                st = n + 3;
            }
            if (st >= 0 && st < 19) w[st] += wt;
        }
    }
    int best = 0;
    for (int i = 1; i < 19; i++)
        if (w[i] > w[best]) best = i;
    return best;
}

struct RawObject {
    int type = 0;  // 0 model, 1 support, 2 other/solidsupport/surface
    bool hasMesh = false;
    std::vector<float> pos;
    std::vector<uint32_t> idx;
    std::vector<uint32_t> mat;     // per-triangle material color (kNoColor = none)
    std::vector<uint32_t> corner;  // optional, 3 per triangle (gradients / textures)
    bool cornerOn = false;
    std::vector<uint8_t> paint;    // optional, per-triangle painted extruder
    struct Comp {
        std::string path;  // normalized part name, empty = same part
        uint32_t objectid = 0;
        M4 xf;
    };
    std::vector<Comp> comps;
    int firstMesh = -1;  // MeshModel mesh index of the first materialization
    std::map<int, int> variants;  // extruder -> mesh index
};

struct TexGroup {
    uint32_t texid = 0;
    std::vector<float> uv;
};

struct Part {
    std::string name;  // normalized
    std::unordered_map<uint32_t, RawObject> objects;
    struct Item {
        uint32_t objectid = 0;
        std::string path;
        M4 xf;
    };
    std::vector<Item> build;
};

// ---- slicer metadata ----
struct SlicerInfo {
    std::vector<uint32_t> filament;  // colors per extruder (index 0 = extruder 1)
    std::unordered_map<uint32_t, int> objExtruder;
    std::map<std::pair<uint32_t, uint32_t>, int> partExtruder;      // (object, part) -> extruder
    std::set<std::pair<uint32_t, uint32_t>> partSkip;               // modifier / negative / support volumes
    std::vector<std::vector<std::pair<uint32_t, int>>> plates;      // (object id, instance id)
    struct Volume {
        uint32_t first = 0, last = 0;
        int extruder = 0;
        bool skip = false;
    };
    std::unordered_map<uint32_t, std::vector<Volume>> prusaVolumes;  // object id -> volumes (triangle ranges)
    bool any() const { return !filament.empty(); }
};

class Loader {
public:
    Loader(const ZipReader& z, const Deadline& dl) : zip_(z), dl_(dl) {}

    std::unique_ptr<MeshModel> run(std::string& err) {
        readSlicerInfo();
        std::string root = findRootModel();
        if (root.empty()) { err = "no 3D model part"; return nullptr; }
        Part* rp = part(root);
        if (!rp) { err = partErr_.empty() ? "cannot read model part" : partErr_; return nullptr; }
        if (rp->build.empty()) {  // no build section: show every object that isn't referenced by another
            std::set<uint32_t> referenced;
            for (auto& [id, o] : rp->objects)
                for (auto& c : o.comps)
                    if (c.path.empty() || c.path == rp->name) referenced.insert(c.objectid);
            for (auto& [id, o] : rp->objects)
                if (!referenced.count(id)) rp->build.push_back({id, {}, M4()});
        }
        auto model = std::make_unique<MeshModel>();
        model_ = model.get();
        // Plate filter (Bambu / Orca projects): show the first non-empty plate like the slicer does.
        std::set<std::pair<uint32_t, int>> onPlate;
        for (auto& pl : info_.plates)
            if (!pl.empty()) {
                onPlate.insert(pl.begin(), pl.end());
                break;
            }
        for (int pass = 0; pass < 2; pass++) {
            std::unordered_map<uint32_t, int> instCount;
            for (const Part::Item& it : rp->build) {
                if (dl_.expired()) break;
                int instIdx = instCount[it.objectid]++;
                if (pass == 0 && !onPlate.empty() && !onPlate.count({it.objectid, instIdx})) continue;
                Part* p = it.path.empty() ? rp : part(it.path);
                if (!p) continue;
                int ext = 1;
                auto oe = info_.objExtruder.find(it.objectid);
                if (oe != info_.objExtruder.end()) ext = oe->second;
                addObject(p, it.objectid, it.objectid, it.xf, 0, ext);
            }
            if (!model->inst.empty() || onPlate.empty()) break;
        }
        if (model->inst.empty()) {
            err = partErr_.empty() ? "no meshes in 3MF" : partErr_;
            return nullptr;
        }
        model->up = Up::Z;
        return model;
    }

    // Embedded package thumbnail (fallback when geometry can't be shown).
    bool thumbnail(std::vector<uint8_t>& out) {
        std::vector<std::string> cands;
        if (const ZipEntry* rels = zip_.find("_rels/.rels")) {
            std::vector<uint8_t> x;
            if (zip_.read(*rels, x, 4u << 20)) {
                XmlScanner sc((const char*)x.data(), x.size());
                XmlTag t;
                while (sc.next(t)) {
                    if (t.closing || t.name != "Relationship") continue;
                    std::string_view type, target;
                    t.attr("Type", type);
                    t.attr("Target", target);
                    if (type.size() >= 9 && type.substr(type.size() - 9) == "thumbnail") cands.push_back(XmlUnescape(target));
                }
            }
        }
        cands.push_back("Metadata/plate_1.png");
        cands.push_back("Metadata/thumbnail.png");
        cands.push_back("Auxiliaries/.thumbnails/thumbnail_middle.png");
        cands.push_back("Auxiliaries/.thumbnails/thumbnail_3mf.png");
        for (const std::string& c : cands) {
            const ZipEntry* e = zip_.find(c);
            if (e && zip_.read(*e, out, 64u << 20) && !out.empty()) return true;
        }
        for (const ZipEntry& e : zip_.entries()) {
            const std::string& n = e.norm;
            if (n.size() > 4 && (n.compare(n.size() - 4, 4, ".png") == 0 || n.compare(n.size() - 4, 4, ".jpg") == 0) &&
                (n.rfind("metadata/", 0) == 0 || n.find("thumbnail") != std::string::npos) && zip_.read(e, out, 64u << 20))
                return true;
        }
        return false;
    }

private:
    const ZipReader& zip_;
    const Deadline& dl_;
    SlicerInfo info_;
    std::unordered_map<std::string, std::unique_ptr<Part>> parts_;
    std::unordered_map<std::string, std::unique_ptr<Image>> textures_;
    MeshModel* model_ = nullptr;
    std::string partErr_;
    size_t totalTris_ = 0;

    // ---------------------------------------------------------------- package structure
    std::string findRootModel() {
        if (const ZipEntry* rels = zip_.find("_rels/.rels")) {
            std::vector<uint8_t> x;
            if (zip_.read(*rels, x, 4u << 20)) {
                XmlScanner sc((const char*)x.data(), x.size());
                XmlTag t;
                while (sc.next(t)) {
                    if (t.closing || t.name != "Relationship") continue;
                    std::string_view type, target;
                    if (!t.attr("Type", type) || !t.attr("Target", target)) continue;
                    if (type.size() >= 8 && type.substr(type.size() - 8) == "/3dmodel") {
                        std::string tg = ZipNormName(XmlUnescape(target));
                        if (zip_.find(tg)) return tg;
                    }
                }
            }
        }
        if (zip_.find("3D/3dmodel.model")) return ZipNormName("3D/3dmodel.model");
        for (const ZipEntry& e : zip_.entries())
            if (e.norm.size() > 6 && e.norm.compare(e.norm.size() - 6, 6, ".model") == 0) return e.norm;
        return {};
    }

    Part* part(const std::string& rawName) {
        std::string name = ZipNormName(rawName);
        auto it = parts_.find(name);
        if (it != parts_.end()) return it->second.get();
        parts_[name] = nullptr;  // guards against reference cycles
        const ZipEntry* e = zip_.find(name);
        if (!e) return nullptr;
        if (e->flags & 1) { partErr_ = "encrypted 3MF"; return nullptr; }
        std::vector<uint8_t> xml;
        if (!zip_.read(*e, xml, (size_t)3 << 30)) { partErr_ = "cannot decompress model part"; return nullptr; }
        auto p = std::make_unique<Part>();
        p->name = name;
        parseModel(*p, (const char*)xml.data(), xml.size());
        Part* raw = p.get();
        parts_[name] = std::move(p);
        return raw;
    }

    Image* texture(const std::string& path) {
        std::string n = ZipNormName(path);
        auto it = textures_.find(n);
        if (it != textures_.end()) return it->second.get();
        std::unique_ptr<Image> img;
        if (const ZipEntry* e = zip_.find(n)) {
            std::vector<uint8_t> data;
            auto tmp = std::make_unique<Image>();
            if (zip_.read(*e, data, 256u << 20) && DecodeImage(data.data(), data.size(), 512, *tmp)) img = std::move(tmp);
        }
        Image* r = img.get();
        textures_[n] = std::move(img);
        return r;
    }

    // ---------------------------------------------------------------- model XML
    void parseModel(Part& part, const char* x, size_t n) {
        XmlScanner sc(x, n);
        XmlTag t;
        std::unordered_map<uint32_t, std::vector<uint32_t>> colors;  // basematerials + colorgroups
        std::unordered_map<uint32_t, TexGroup> texGroups;
        std::unordered_map<uint32_t, std::string> tex2d;
        std::vector<uint32_t>* curColors = nullptr;
        TexGroup* curTex = nullptr;
        RawObject* obj = nullptr;
        uint32_t objPid = 0, objPindex = 0;
        bool objHasPid = false;
        bool inBuild = false;
        size_t counter = 0;
        while (sc.next(t)) {
            if ((++counter & 0xFFFF) == 0 && dl_.expired()) break;
            std::string_view nm = t.name;
            if (t.closing) {
                if (nm == "object") obj = nullptr;
                else if (nm == "basematerials" || nm == "colorgroup") curColors = nullptr;
                else if (nm == "texture2dgroup") curTex = nullptr;
                else if (nm == "build") inBuild = false;
                continue;
            }
            if (obj) {
                if (nm == "vertex") {
                    double vx = 0, vy = 0, vz = 0;
                    t.attrs([&](std::string_view k, std::string_view v) {
                        if (k.size() == 1) {
                            if (k[0] == 'x') num(v, vx);
                            else if (k[0] == 'y') num(v, vy);
                            else if (k[0] == 'z') num(v, vz);
                        }
                        return true;
                    });
                    obj->pos.push_back((float)vx);
                    obj->pos.push_back((float)vy);
                    obj->pos.push_back((float)vz);
                    continue;
                }
                if (nm == "triangle") {
                    if (totalTris_ >= kMaxTris) continue;
                    uint32_t v[3] = {0, 0, 0}, pid = 0, pi[3] = {0, 0, 0};
                    bool hasPid = false, hasP[3] = {false, false, false};
                    std::string_view paint;
                    t.attrs([&](std::string_view k, std::string_view val) {
                        if (k.size() == 2 && k[0] == 'v' && k[1] >= '1' && k[1] <= '3') toU32(val, v[k[1] - '1']);
                        else if (k.size() == 2 && k[0] == 'p' && k[1] >= '1' && k[1] <= '3') hasP[k[1] - '1'] = toU32(val, pi[k[1] - '1']);
                        else if (k == "pid") hasPid = toU32(val, pid);
                        else if (k == "paint_color" || k == "mmu_segmentation") paint = val;
                        return true;
                    });
                    size_t tri = obj->idx.size() / 3;
                    obj->idx.insert(obj->idx.end(), {v[0], v[1], v[2]});
                    totalTris_++;
                    // material
                    uint32_t usePid = hasPid ? pid : objPid;
                    bool have = hasPid || objHasPid;
                    uint32_t p1 = hasP[0] ? pi[0] : (hasPid ? 0 : objPindex);
                    uint32_t c3[3] = {kNoColor, kNoColor, kNoColor};
                    if (have) {
                        auto cg = colors.find(usePid);
                        if (cg != colors.end()) {
                            auto get = [&](uint32_t i) { return i < cg->second.size() ? cg->second[i] : kNoColor; };
                            c3[0] = get(p1);
                            c3[1] = hasP[1] ? get(pi[1]) : c3[0];
                            c3[2] = hasP[2] ? get(pi[2]) : c3[0];
                        } else {
                            auto tg = texGroups.find(usePid);
                            if (tg != texGroups.end()) {
                                auto ti = tex2d.find(tg->second.texid);
                                Image* img = ti != tex2d.end() ? texture(ti->second) : nullptr;
                                uint32_t q[3] = {p1, hasP[1] ? pi[1] : p1, hasP[2] ? pi[2] : p1};
                                for (int k = 0; k < 3; k++) {
                                    const auto& uv = tg->second.uv;
                                    if (img && (size_t)q[k] * 2 + 1 < uv.size())
                                        c3[k] = img->sample(uv[q[k] * 2], 1.0 - uv[q[k] * 2 + 1]) & 0xFFFFFF;
                                }
                            }
                        }
                    }
                    obj->mat.push_back(c3[0]);
                    if ((c3[1] != c3[0] || c3[2] != c3[0]) && !obj->cornerOn) {
                        obj->cornerOn = true;
                        obj->corner.assign(tri * 3, kNoColor);
                    }
                    if (obj->cornerOn) obj->corner.insert(obj->corner.end(), {c3[0], c3[1], c3[2]});
                    if (!paint.empty()) {
                        int st = paintState(paint);
                        if (st > 0) {
                            if (obj->paint.size() < tri) obj->paint.resize(tri, 0);
                            obj->paint.resize(tri + 1, 0);
                            obj->paint[tri] = (uint8_t)std::min(st, 255);
                        }
                    }
                    continue;
                }
                if (nm == "component") {
                    RawObject::Comp c;
                    t.attrs([&](std::string_view k, std::string_view v) {
                        if (k == "objectid") toU32(v, c.objectid);
                        else if (k == "transform") c.xf = parseTransform(v);
                        else if (k == "path") c.path = ZipNormName(XmlUnescape(v));
                        return true;
                    });
                    if (c.path == part.name) c.path.clear();
                    obj->comps.push_back(std::move(c));
                    continue;
                }
                if (nm == "mesh") { obj->hasMesh = true; continue; }
                continue;
            }
            if (nm == "object") {
                uint32_t id = 0;
                std::string_view type;
                objHasPid = false;
                objPid = objPindex = 0;
                t.attrs([&](std::string_view k, std::string_view v) {
                    if (k == "id") toU32(v, id);
                    else if (k == "type") type = v;
                    else if (k == "pid") objHasPid = toU32(v, objPid);
                    else if (k == "pindex") toU32(v, objPindex);
                    return true;
                });
                obj = &part.objects[id];
                obj->type = type == "support" ? 1 : (type.empty() || type == "model" ? 0 : 2);
                if (t.selfClose) obj = nullptr;
                continue;
            }
            if (nm == "basematerials" || nm == "colorgroup") {
                uint32_t id = 0;
                std::string_view v;
                if (t.attr("id", v)) toU32(v, id);
                curColors = &colors[id];
                if (t.selfClose) curColors = nullptr;
                continue;
            }
            if ((nm == "base" || nm == "color") && curColors) {
                std::string_view v;
                uint32_t c = kColor3MF;
                if (t.attr(nm == "base" ? "displaycolor" : "color", v)) ParseHexColor(v, c);
                curColors->push_back(c & 0xFFFFFF);
                continue;
            }
            if (nm == "texture2d") {
                uint32_t id = 0;
                std::string path;
                t.attrs([&](std::string_view k, std::string_view v) {
                    if (k == "id") toU32(v, id);
                    else if (k == "path") path = XmlUnescape(v);
                    return true;
                });
                tex2d[id] = path;
                continue;
            }
            if (nm == "texture2dgroup") {
                uint32_t id = 0, texid = 0;
                t.attrs([&](std::string_view k, std::string_view v) {
                    if (k == "id") toU32(v, id);
                    else if (k == "texid") toU32(v, texid);
                    return true;
                });
                curTex = &texGroups[id];
                curTex->texid = texid;
                if (t.selfClose) curTex = nullptr;
                continue;
            }
            if (nm == "tex2coord" && curTex) {
                double u = 0, v = 0;
                t.attrs([&](std::string_view k, std::string_view val) {
                    if (k == "u") num(val, u);
                    else if (k == "v") num(val, v);
                    return true;
                });
                curTex->uv.push_back((float)u);
                curTex->uv.push_back((float)v);
                continue;
            }
            if (nm == "build") { inBuild = !t.selfClose; continue; }
            if (nm == "item" && inBuild) {
                Part::Item it;
                t.attrs([&](std::string_view k, std::string_view v) {
                    if (k == "objectid") toU32(v, it.objectid);
                    else if (k == "transform") it.xf = parseTransform(v);
                    else if (k == "path") it.path = ZipNormName(XmlUnescape(v));
                    return true;
                });
                if (it.path == part.name) it.path.clear();
                part.build.push_back(std::move(it));
                continue;
            }
        }
        for (auto& [id, o] : part.objects) {
            if (!o.paint.empty()) o.paint.resize(o.idx.size() / 3, 0);
            if (o.cornerOn) o.corner.resize(o.idx.size(), kNoColor);
        }
    }

    // ---------------------------------------------------------------- instancing
    void addObject(Part* p, uint32_t objId, uint32_t rootId, const M4& xf, int depth, int extruder) {
        if (depth > 24 || dl_.expired()) return;
        auto it = p->objects.find(objId);
        if (it == p->objects.end()) return;
        RawObject& o = it->second;
        if (!o.idx.empty()) {
            int mesh = materialize(o, depth == 0 ? objId : 0, extruder);
            if (mesh >= 0) model_->inst.push_back({(uint32_t)mesh, xf});
        }
        for (const RawObject::Comp& c : o.comps) {
            int ext = extruder;
            if (depth == 0) {
                if (info_.partSkip.count({rootId, c.objectid})) continue;  // modifier / negative / support volume
                auto pe = info_.partExtruder.find({rootId, c.objectid});
                if (pe != info_.partExtruder.end() && pe->second > 0) ext = pe->second;
            }
            Part* cp = c.path.empty() ? p : part(c.path);
            if (!cp) continue;
            addObject(cp, c.objectid, rootId, xf * c.xf, depth + 1, ext);
        }
    }

    uint32_t filamentColor(int ext) const {
        if (info_.filament.empty()) return kColor3MF;
        size_t i = (size_t)std::max(1, ext) - 1;
        if (i >= info_.filament.size()) i = 0;
        return info_.filament[i];
    }

    // Builds (once per extruder variant) the drawable mesh for an object.
    int materialize(RawObject& o, uint32_t prusaObjId, int extruder) {
        int key = info_.any() ? extruder : 0;
        auto v = o.variants.find(key);
        if (v != o.variants.end()) return v->second;
        const size_t ntri = o.idx.size() / 3;
        const std::vector<SlicerInfo::Volume>* vols = nullptr;
        if (prusaObjId) {
            auto pv = info_.prusaVolumes.find(prusaObjId);
            if (pv != info_.prusaVolumes.end()) vols = &pv->second;
        }
        auto volumeOf = [&](size_t t) -> const SlicerInfo::Volume* {
            if (!vols) return nullptr;
            for (const auto& vo : *vols)
                if (t >= vo.first && t <= vo.last) return &vo;
            return nullptr;
        };
        MeshData md;
        bool first = o.firstMesh < 0;
        if (first) {
            md.pos = std::move(o.pos);
        } else {
            md.pos = model_->meshes[o.firstMesh].pos;
        }
        const bool slicer = info_.any();
        const bool corners = !slicer && o.corner.size() == o.idx.size();
        md.color = LiftDark(slicer ? filamentColor(extruder) : kColor3MF);
        md.idx.reserve(o.idx.size());
        md.tcol.reserve(ntri);
        std::vector<float> cpos;
        std::vector<uint32_t> cvcol;
        const size_t nv = md.pos.size() / 3;
        for (size_t t = 0; t < ntri; t++) {
            const SlicerInfo::Volume* vo = volumeOf(t);
            if (vo && vo->skip) continue;
            uint32_t a = o.idx[3 * t], b = o.idx[3 * t + 1], c = o.idx[3 * t + 2];
            if (a >= nv || b >= nv || c >= nv) continue;
            uint32_t col;
            if (slicer) {
                int e = (vo && vo->extruder > 0) ? vo->extruder : extruder;
                if (t < o.paint.size() && o.paint[t]) e = o.paint[t];
                col = filamentColor(e);
            } else {
                col = o.mat[t] != kNoColor ? o.mat[t] : kColor3MF;
            }
            col = LiftDark(col);
            if (corners) {
                uint32_t base = (uint32_t)(cpos.size() / 3);
                const uint32_t q[3] = {a, b, c};
                for (int k = 0; k < 3; k++) {
                    cpos.insert(cpos.end(), {md.pos[3 * q[k]], md.pos[3 * q[k] + 1], md.pos[3 * q[k] + 2]});
                    uint32_t cc = o.corner[3 * t + k];
                    cvcol.push_back(LiftDark(cc != kNoColor ? cc : col));
                }
                md.idx.insert(md.idx.end(), {base, base + 1, base + 2});
            } else {
                md.idx.insert(md.idx.end(), {a, b, c});
                md.tcol.push_back(col);
            }
        }
        if (corners) {
            md.pos = std::move(cpos);
            md.vcol = std::move(cvcol);
            md.tcol.clear();
        }
        if (first) o.idx.shrink_to_fit();
        if (md.idx.empty()) {
            o.variants[key] = -1;
            if (first) {  // keep positions for a later variant
                o.pos = std::move(md.pos);
            }
            return -1;
        }
        model_->meshes.push_back(std::move(md));
        int idx = (int)model_->meshes.size() - 1;
        if (first && !corners) o.firstMesh = idx;
        else if (first) {  // corner meshes are unwelded: keep original positions for other variants
            o.firstMesh = -1;
        }
        o.variants[key] = idx;
        return idx;
    }

    // ---------------------------------------------------------------- slicer configs
    void readSlicerInfo() {
        std::vector<uint8_t> buf;
        // Bambu Studio / Orca Slicer
        if (const ZipEntry* e = zip_.find("Metadata/project_settings.config")) {
            JVal js;
            if (zip_.read(*e, buf, 64u << 20) && ParseJson((const char*)buf.data(), buf.size(), js)) {
                if (const JVal* fc = js.get("filament_colour"))
                    for (const JVal& c : fc->arr) {
                        uint32_t col;
                        info_.filament.push_back(ParseHexColor(c.strOr(""), col) ? col : kColor3MF);
                    }
            }
        }
        if (const ZipEntry* e = zip_.find("Metadata/model_settings.config"))
            if (zip_.read(*e, buf, 64u << 20)) parseBambuModelSettings((const char*)buf.data(), buf.size());
        // PrusaSlicer
        if (info_.filament.empty()) {
            if (const ZipEntry* e = zip_.find("Metadata/Slic3r_PE.config"))
                if (zip_.read(*e, buf, 64u << 20)) parsePrusaColors(std::string_view((const char*)buf.data(), buf.size()));
        }
        if (const ZipEntry* e = zip_.find("Metadata/Slic3r_PE_model.config"))
            if (zip_.read(*e, buf, 64u << 20)) parsePrusaModel((const char*)buf.data(), buf.size());
        if (info_.filament.size() > 64) info_.filament.resize(64);
    }

    void parseBambuModelSettings(const char* x, size_t n) {
        XmlScanner sc(x, n);
        XmlTag t;
        uint32_t obj = 0, partId = 0;
        bool inObj = false, inPart = false, inPlate = false, inInst = false;
        uint32_t instObj = 0;
        int instId = 0;
        bool instHasObj = false;
        while (sc.next(t)) {
            std::string_view nm = t.name;
            if (t.closing) {
                if (nm == "object") inObj = false;
                else if (nm == "part") inPart = false;
                else if (nm == "plate") inPlate = false;
                else if (nm == "model_instance") {
                    if (inPlate && instHasObj && !info_.plates.empty()) info_.plates.back().push_back({instObj, instId});
                    inInst = false;
                }
                continue;
            }
            if (nm == "object" && !inPlate) {
                std::string_view v;
                obj = 0;
                if (t.attr("id", v)) toU32(v, obj);
                inObj = !t.selfClose;
            } else if (nm == "part" && inObj) {
                std::string_view v;
                partId = 0;
                if (t.attr("id", v)) toU32(v, partId);
                if (t.attr("subtype", v) && v != "normal_part") info_.partSkip.insert({obj, partId});
                inPart = !t.selfClose;
            } else if (nm == "plate") {
                info_.plates.emplace_back();
                inPlate = !t.selfClose;
            } else if (nm == "model_instance" && inPlate) {
                inInst = !t.selfClose;
                instHasObj = false;
                instId = 0;
            } else if (nm == "metadata") {
                std::string_view k, v;
                if (!t.attr("key", k) || !t.attr("value", v)) continue;
                if (inInst) {
                    uint32_t u = 0;
                    if (k == "object_id" && toU32(v, u)) { instObj = u; instHasObj = true; }
                    else if (k == "instance_id" && toU32(v, u)) instId = (int)u;
                } else if (k == "extruder") {
                    uint32_t u = 0;
                    if (!toU32(v, u)) continue;
                    if (inPart) info_.partExtruder[{obj, partId}] = (int)u;
                    else if (inObj) info_.objExtruder[obj] = (int)u;
                }
            }
        }
    }

    void parsePrusaColors(std::string_view s) {
        auto listFor = [&](std::string_view key) {
            std::vector<std::string_view> out;
            size_t k = s.find(key);
            while (k != std::string_view::npos) {
                size_t eq = s.find('=', k);
                if (eq != std::string_view::npos && s.substr(k + key.size(), eq - k - key.size()).find_first_not_of(" \t") == std::string_view::npos) {
                    size_t eol = s.find('\n', eq);
                    std::string_view val = s.substr(eq + 1, eol == std::string_view::npos ? std::string_view::npos : eol - eq - 1);
                    size_t st = 0;
                    for (size_t i = 0; i <= val.size(); i++)
                        if (i == val.size() || val[i] == ';') {
                            out.push_back(val.substr(st, i - st));
                            st = i + 1;
                        }
                    return out;
                }
                k = s.find(key, k + 1);
            }
            return out;
        };
        auto ext = listFor("extruder_colour");
        auto fil = listFor("filament_colour");
        size_t n = std::max(ext.size(), fil.size());
        for (size_t i = 0; i < n; i++) {
            uint32_t c;
            if (i < ext.size() && ParseHexColor(ext[i], c)) info_.filament.push_back(c);
            else if (i < fil.size() && ParseHexColor(fil[i], c)) info_.filament.push_back(c);
            else info_.filament.push_back(kColor3MF);
        }
    }

    void parsePrusaModel(const char* x, size_t n) {
        XmlScanner sc(x, n);
        XmlTag t;
        uint32_t obj = 0;
        bool inObj = false;
        SlicerInfo::Volume* vol = nullptr;
        while (sc.next(t)) {
            std::string_view nm = t.name;
            if (t.closing) {
                if (nm == "object") inObj = false;
                else if (nm == "volume") vol = nullptr;
                continue;
            }
            if (nm == "object") {
                std::string_view v;
                obj = 0;
                if (t.attr("id", v)) toU32(v, obj);
                inObj = !t.selfClose;
            } else if (nm == "volume" && inObj) {
                SlicerInfo::Volume vo;
                std::string_view v;
                if (t.attr("firstid", v)) toU32(v, vo.first);
                if (t.attr("lastid", v)) toU32(v, vo.last);
                auto& list = info_.prusaVolumes[obj];
                list.push_back(vo);
                vol = t.selfClose ? nullptr : &list.back();
            } else if (nm == "metadata") {
                std::string_view type, k, v;
                t.attr("type", type);
                if (!t.attr("key", k) || !t.attr("value", v)) continue;
                if (vol && type == "volume") {
                    uint32_t u;
                    if (k == "extruder" && toU32(v, u)) vol->extruder = (int)u;
                    else if (k == "modifier" && v == "1") vol->skip = true;
                    else if (k == "volume_type" && v != "ModelPart") vol->skip = true;
                } else if (inObj && type == "object" && k == "extruder") {
                    uint32_t u;
                    if (toU32(v, u)) info_.objExtruder[obj] = (int)u;
                }
            }
        }
    }
};

}  // namespace

std::unique_ptr<Model> Load3MF(Source& src, const Deadline& dl, std::string& err, std::vector<uint8_t>* thumbOut) {
    std::vector<char> buf;
    if (!readAll(src, buf, 2000ull << 20)) { err = "read failed / too large"; return nullptr; }
    ZipReader zip;
    if (!zip.open((const uint8_t*)buf.data(), buf.size())) { err = "not a ZIP package"; return nullptr; }
    Loader ld(zip, dl);
    std::unique_ptr<MeshModel> m;
    try {
        m = ld.run(err);
    } catch (const std::bad_alloc&) {
        m.reset();
        err = "out of memory";
    }
    if (!m && thumbOut) ld.thumbnail(*thumbOut);
    return m;
}

}  // namespace tt
