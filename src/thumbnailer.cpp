// TotalThumbs - sniff the content, load, render; fall back to a placeholder no matter what.
#include "thumbnailer.h"
#include "loaders.h"
#include "render.h"
#include "textutil.h"
#include "image.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <propidl.h>

namespace tt {
namespace {

enum class Fmt { Unknown, STL, OBJ, STEP, FBX, OLE, TMF, GLTF, USD };

std::string lowerExt(const std::wstring& name) {
    size_t slash = name.find_last_of(L"\\/");
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return {};
    std::string e;
    for (size_t i = dot + 1; i < name.size() && e.size() < 8; i++) {
        wchar_t c = name[i];
        if (c < 128) e.push_back((char)std::tolower((int)c));
    }
    return e;
}

Fmt sniff(Source& src, const std::string& ext) {
    std::vector<char> head(8192);
    size_t got = 0;
    if (src.rewind()) {
        while (got < head.size()) {
            size_t r = src.read(head.data() + got, head.size() - got);
            if (!r) break;
            got += r;
        }
    }
    head.resize(got);
    std::string_view h(head.data(), head.size());
    std::string_view t = h;
    if (t.size() >= 3 && (unsigned char)t[0] == 0xEF && (unsigned char)t[1] == 0xBB && (unsigned char)t[2] == 0xBF) t.remove_prefix(3);
    t = trimLeft(t);
    if (h.size() >= 4 && h.substr(0, 4) == std::string_view("PK\x03\x04", 4)) {
        if (ext == "usdz") return Fmt::USD;
        if (ext == "3mf") return Fmt::TMF;
        // first local file header name decides: USDZ starts with its root layer
        if (h.size() >= 30) {
            size_t nl = (unsigned char)h[26] | ((unsigned char)h[27] << 8);
            std::string first(h.substr(30, std::min<size_t>(nl, h.size() > 30 ? h.size() - 30 : 0)));
            for (auto& c : first) c = (char)std::tolower((unsigned char)c);
            auto ends = [&](const char* sfx) { size_t n = std::strlen(sfx); return first.size() >= n && first.compare(first.size() - n, n, sfx) == 0; };
            if (ends(".usdc") || ends(".usda") || ends(".usd")) return Fmt::USD;
            if (first.find("3d/") != std::string::npos || first.find("content_types") != std::string::npos || first.find("_rels") != std::string::npos ||
                first.find("metadata/") != std::string::npos)
                return Fmt::TMF;
        }
        return Fmt::TMF;
    }
    if (h.size() >= 12 && h.substr(0, 4) == "glTF") return Fmt::GLTF;
    if (h.size() >= 8 && h.substr(0, 8) == "PXR-USDC") return Fmt::USD;
    if (startsWithNoCase(t, "#usda")) return Fmt::USD;
    if (!t.empty() && t[0] == '{' && (ext == "gltf" || ext == "glb" || h.find("\"asset\"") != std::string_view::npos)) return Fmt::GLTF;
    if (startsWithNoCase(t, "ISO-10303-21")) return Fmt::STEP;
    if (h.size() >= 18 && h.substr(0, 18) == "Kaydara FBX Binary") return Fmt::FBX;
    if (startsWithNoCase(t, "; FBX") || h.find("FBXHeaderExtension") != std::string_view::npos) return Fmt::FBX;
    static const unsigned char ole[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    if (h.size() >= 8 && std::memcmp(h.data(), ole, 8) == 0) return Fmt::OLE;
    if (h.size() >= 84) {
        uint32_t n;
        std::memcpy(&n, h.data() + 80, 4);
        if (src.size() == 84ull + 50ull * n && !LooksLikeAsciiStl(h.data(), h.size())) return Fmt::STL;
    }
    if (LooksLikeAsciiStl(h.data(), h.size())) return Fmt::STL;
    if (h.find("DATA;") != std::string_view::npos && h.find("HEADER;") != std::string_view::npos) return Fmt::STEP;
    if (ext == "3mf" || ext == "glb" || ext == "gltf" || ext == "usdz" || ext == "usdc" || ext == "usda" || ext == "usd") {
        if (ext == "3mf") return Fmt::TMF;
        if (ext == "glb" || ext == "gltf") return Fmt::GLTF;
        return Fmt::USD;
    }
    // OBJ: text with typical statements
    bool binary = h.find('\0') != std::string_view::npos;
    if (!binary && (ext == "obj" || h.find("\nv ") != std::string_view::npos || startsWithNoCase(t, "v ") ||
                    h.find("\nf ") != std::string_view::npos || h.find("mtllib") != std::string_view::npos))
        return Fmt::OBJ;
    if (ext == "stl") return Fmt::STL;
    if (ext == "obj") return binary ? Fmt::Unknown : Fmt::OBJ;  // binary .obj = compiler object file, not ours
    if (ext == "step" || ext == "stp" || ext == "p21") return Fmt::STEP;
    if (ext == "fbx" || ext == "fpx") return Fmt::FBX;
    if (ext == "3mf") return Fmt::TMF;
    if (ext == "glb" || ext == "gltf") return Fmt::GLTF;
    if (ext == "usdz" || ext == "usdc" || ext == "usda" || ext == "usd") return Fmt::USD;
    if (h.size() >= 84) return Fmt::STL;  // last guess: headerless binary STL
    return Fmt::Unknown;
}

const char* fmtName(Fmt f) {
    switch (f) {
        case Fmt::STL: return "STL";
        case Fmt::OBJ: return "OBJ";
        case Fmt::STEP: return "STEP";
        case Fmt::FBX: return "FBX";
        case Fmt::OLE: return "FPX";
        case Fmt::TMF: return "3MF";
        case Fmt::GLTF: return "GLTF";
        case Fmt::USD: return "USD";
        default: return "3D";
    }
}

// ---- FlashPix (OLE structured storage): use the embedded summary-info thumbnail ----
bool flashPixThumb(Source& src, int N, std::vector<uint32_t>& out) {
    std::vector<char> data;
    if (!readAll(src, data, 512ull << 20) || data.empty()) return false;
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, data.size());
    if (!hg) return false;
    void* p = GlobalLock(hg);
    if (!p) { GlobalFree(hg); return false; }
    std::memcpy(p, data.data(), data.size());
    GlobalUnlock(hg);
    ILockBytes* lb = nullptr;
    if (FAILED(CreateILockBytesOnHGlobal(hg, TRUE, &lb))) { GlobalFree(hg); return false; }
    bool ok = false;
    IStorage* stg = nullptr;
    if (SUCCEEDED(StgOpenStorageOnILockBytes(lb, nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &stg))) {
        IPropertySetStorage* pss = nullptr;
        if (SUCCEEDED(stg->QueryInterface(IID_IPropertySetStorage, (void**)&pss))) {
            IPropertyStorage* ps = nullptr;
            if (SUCCEEDED(pss->Open(FMTID_SummaryInformation, STGM_READ | STGM_SHARE_EXCLUSIVE, &ps))) {
                PROPSPEC spec;
                spec.ulKind = PRSPEC_PROPID;
                spec.propid = PIDSI_THUMBNAIL;
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(ps->ReadMultiple(1, &spec, &pv)) && pv.vt == VT_CF && pv.pclipdata && pv.pclipdata->cbSize > 8 + sizeof(BITMAPINFOHEADER)) {
                    const uint8_t* cd = pv.pclipdata->pClipData;
                    size_t cdLen = pv.pclipdata->cbSize - 4;
                    int32_t fmt;
                    std::memcpy(&fmt, cd, 4);
                    if ((int32_t)pv.pclipdata->ulClipFmt == -1 && fmt == CF_DIB) {
                        const uint8_t* dib = cd + 4;
                        size_t dibLen = cdLen - 4;
                        BITMAPINFOHEADER bih;
                        std::memcpy(&bih, dib, sizeof(bih));
                        int w = bih.biWidth, hgt = std::abs(bih.biHeight);
                        int bpp = bih.biBitCount;
                        bool topDown = bih.biHeight < 0;
                        size_t palCount = bpp <= 8 ? (bih.biClrUsed ? bih.biClrUsed : (1u << bpp)) : 0;
                        size_t off = bih.biSize + palCount * 4 + (bih.biCompression == BI_BITFIELDS ? 12 : 0);
                        size_t stride = ((size_t)w * bpp + 31) / 32 * 4;
                        if (w > 0 && hgt > 0 && (bpp == 24 || bpp == 32 || bpp == 8) && off + stride * hgt <= dibLen) {
                            const uint8_t* pal = dib + bih.biSize;
                            auto px = [&](int x, int y) -> uint32_t {
                                int row = topDown ? y : (hgt - 1 - y);
                                const uint8_t* r = dib + off + stride * row;
                                if (bpp == 8) {
                                    const uint8_t* c = pal + 4 * r[x];
                                    return rgb(c[2], c[1], c[0]);
                                }
                                const uint8_t* c = r + x * (bpp / 8);
                                return rgb(c[2], c[1], c[0]);
                            };
                            out.assign((size_t)N * N, 0);
                            double sc = std::min((double)N / w, (double)N / hgt);
                            int dw = std::max(1, (int)(w * sc)), dh = std::max(1, (int)(hgt * sc));
                            int ox = (N - dw) / 2, oy = (N - dh) / 2;
                            for (int y = 0; y < dh; y++)
                                for (int x = 0; x < dw; x++) {
                                    int sx = std::min(w - 1, (int)((x + 0.5) / sc)), sy = std::min(hgt - 1, (int)((y + 0.5) / sc));
                                    out[(size_t)(oy + y) * N + (ox + x)] = 0xFF000000u | px(sx, sy);
                                }
                            ok = true;
                        }
                    }
                }
                PropVariantClear(&pv);
                ps->Release();
            }
            pss->Release();
        }
        stg->Release();
    }
    lb->Release();
    return ok;
}

ThumbResult makeImpl(Source& src, const std::wstring& nameHint, int size, bool showBadge, std::vector<uint32_t>& px, double limit) {
    ThumbResult res;
    std::string ext = lowerExt(nameHint);
    Fmt f = sniff(src, ext);
    res.format = fmtName(f);
    RenderParams rp;
    rp.size = size;
    rp.showBadge = showBadge;
    std::string badge = ext;
    for (auto& c : badge) c = (char)std::toupper((unsigned char)c);
    if (badge.empty() || badge.size() > 4) badge = fmtName(f);
    rp.badge = badge;

    Deadline dl(limit);
    std::unique_ptr<Model> m;
    std::string err;
    switch (f) {
        case Fmt::STL: m = LoadSTL(src, dl, err); break;
        case Fmt::OBJ: m = LoadOBJ(src, dl, err); break;
        case Fmt::STEP: m = LoadSTEP(src, dl, err); break;
        case Fmt::FBX: m = LoadFBX(src, dl, err); break;
        case Fmt::TMF: {
            std::vector<uint8_t> thumb;
            m = Load3MF(src, dl, err, &thumb);
            if (!m && !thumb.empty()) {
                Image img;
                if (DecodeImage(thumb.data(), thumb.size(), std::max(size, 64), img)) {
                    ImageToThumb(img, size, px);
                    res.rendered = true;
                    res.error = "embedded thumbnail (" + err + ")";
                    return res;
                }
            }
            break;
        }
        case Fmt::GLTF: {
            std::wstring dir;
            size_t slash = nameHint.find_last_of(L"\\/");
            if (slash != std::wstring::npos && slash > 0) dir = nameHint.substr(0, slash);
            m = LoadGLTF(src, dl, err, dir);
            break;
        }
        case Fmt::USD: m = LoadUSD(src, dl, err); break;
        case Fmt::OLE:
            if (flashPixThumb(src, size, px)) {
                res.rendered = true;
                return res;
            }
            err = "no embedded FlashPix thumbnail";
            break;
        default:
            err = "unknown format";
            res.handled = false;
            break;
    }
    if (m) {
        Deadline rdl(limit);  // fresh budget for rendering
        if (RenderModel(*m, rp, px, rdl)) {
            res.rendered = true;
            return res;
        }
        err = "nothing drawable";
    }
    res.error = err;
    RenderFallback(rp, px);
    return res;
}

}  // namespace

ThumbResult MakeThumbnail(Source& src, const std::wstring& nameHint, int size, bool showBadge, std::vector<uint32_t>& px, double limit) {
    size = std::clamp(size, 16, 2560);
    try {
        return makeImpl(src, nameHint, size, showBadge, px, limit);
    } catch (const std::bad_alloc&) {
        ThumbResult r;
        r.error = "out of memory";
        px.clear();
        px.shrink_to_fit();
        RenderParams rp;
        rp.size = size;
        rp.badge = "3D";
        RenderFallback(rp, px);
        return r;
    } catch (...) {  // with /EHa this also catches access violations from corrupt input
        ThumbResult r;
        r.error = "exception";
        RenderParams rp;
        rp.size = size;
        rp.badge = "3D";
        RenderFallback(rp, px);
        return r;
    }
}

}  // namespace tt
