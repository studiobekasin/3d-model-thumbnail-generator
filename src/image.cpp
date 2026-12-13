// TotalThumbs - WIC image decoding
#include "image.h"
#include "geom.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincodec.h>

namespace tt {

namespace {

template <class T>
struct ComPtr {
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

inline int wrapCoord(int i, int n, int mode) {
    if (n <= 1) return 0;
    if (mode == 1) return std::clamp(i, 0, n - 1);
    if (mode == 2) {
        int period = 2 * n;
        int m = i % period;
        if (m < 0) m += period;
        return m < n ? m : period - 1 - m;
    }
    int m = i % n;
    return m < 0 ? m + n : m;
}

bool decodeWith(IWICImagingFactory* fac, const uint8_t* data, size_t n, int maxDim, Image& out) {
    bool ok = false;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (SUCCEEDED(fac->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)data, (DWORD)n)) &&
        SUCCEEDED(fac->CreateDecoderFromStream(st.p, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame))) {
        UINT w = 0, h = 0;
        frame->GetSize(&w, &h);
        if (w > 0 && h > 0 && w <= 65536 && h <= 65536) {
            IWICBitmapSource* src = frame.p;
            ComPtr<IWICBitmapScaler> sc;
            UINT tw = w, th = h;
            if (maxDim > 0 && (int)std::max(w, h) > maxDim) {
                double f = (double)maxDim / std::max(w, h);
                tw = std::max<UINT>(1, (UINT)(w * f + 0.5));
                th = std::max<UINT>(1, (UINT)(h * f + 0.5));
                if (SUCCEEDED(fac->CreateBitmapScaler(&sc)) &&
                    SUCCEEDED(sc->Initialize(frame.p, tw, th, WICBitmapInterpolationModeFant)))
                    src = sc.p;
                else { tw = w; th = h; }
            }
            ComPtr<IWICFormatConverter> cv;
            if ((uint64_t)tw * th <= (64ull << 20) && SUCCEEDED(fac->CreateFormatConverter(&cv)) &&
                SUCCEEDED(cv->Initialize(src, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom))) {
                out.px.resize((size_t)tw * th);
                if (SUCCEEDED(cv->CopyPixels(nullptr, tw * 4, (UINT)(out.px.size() * 4), (BYTE*)out.px.data()))) {
                    out.w = (int)tw;
                    out.h = (int)th;
                    ok = true;
                } else {
                    out.px.clear();
                }
            }
        }
    }
    return ok;
}

}  // namespace

uint32_t Image::sample(double u, double v, int wrapS, int wrapT) const {
    if (!valid()) return 0xFFFFFFFFu;
    if (!std::isfinite(u) || !std::isfinite(v)) return px[0];
    // keep coordinates in a sane range before converting to int
    if (wrapS == 0 && std::fabs(u) > 1e6) u = u - std::floor(u);
    if (wrapT == 0 && std::fabs(v) > 1e6) v = v - std::floor(v);
    u = std::clamp(u, -1e6, 1e6);
    v = std::clamp(v, -1e6, 1e6);
    double x = u * w - 0.5, y = v * h - 0.5;
    int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    double fx = x - x0, fy = y - y0;
    int xa = wrapCoord(x0, w, wrapS), xb = wrapCoord(x0 + 1, w, wrapS);
    int ya = wrapCoord(y0, h, wrapT), yb = wrapCoord(y0 + 1, h, wrapT);
    uint32_t c00 = px[(size_t)ya * w + xa], c10 = px[(size_t)ya * w + xb];
    uint32_t c01 = px[(size_t)yb * w + xa], c11 = px[(size_t)yb * w + xb];
    auto ch = [&](int sh) {
        double a = ((c00 >> sh) & 255) * (1 - fx) + ((c10 >> sh) & 255) * fx;
        double b = ((c01 >> sh) & 255) * (1 - fx) + ((c11 >> sh) & 255) * fx;
        return (uint32_t)std::clamp((int)(a * (1 - fy) + b * fy + 0.5), 0, 255);
    };
    return (ch(24) << 24) | (ch(16) << 16) | (ch(8) << 8) | ch(0);
}

uint32_t Image::average() const {
    if (avgDone_) return avg_;
    avgDone_ = true;
    avg_ = 0xFFFFFFFFu;
    if (!valid()) return avg_;
    uint64_t r = 0, g = 0, b = 0, n = 0;
    size_t step = std::max<size_t>(1, px.size() / 65536);
    for (size_t i = 0; i < px.size(); i += step) {
        uint32_t c = px[i];
        if (((c >> 24) & 255) < 16) continue;
        r += (c >> 16) & 255;
        g += (c >> 8) & 255;
        b += c & 255;
        n++;
    }
    if (n) avg_ = 0xFF000000u | (uint32_t)((r / n) << 16) | (uint32_t)((g / n) << 8) | (uint32_t)(b / n);
    return avg_;
}

bool DecodeImage(const uint8_t* data, size_t n, int maxDim, Image& out) {
    out = Image();
    if (!data || n < 8 || n > 0x7FFFFFFF) return false;
    bool uninit = false;
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> fac;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac.p));
        if (hr == CO_E_NOTINITIALIZED) {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) uninit = true;
            hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac.p));
        }
        if (SUCCEEDED(hr)) ok = decodeWith(fac.p, data, n, maxDim, out);
    }
    if (uninit) CoUninitialize();
    return ok;
}

void ImageToThumb(const Image& img, int N, std::vector<uint32_t>& out) {
    out.assign((size_t)N * N, 0);
    if (!img.valid()) return;
    double sc = std::min((double)N / img.w, (double)N / img.h);
    int dw = std::max(1, (int)(img.w * sc + 0.5)), dh = std::max(1, (int)(img.h * sc + 0.5));
    dw = std::min(dw, N);
    dh = std::min(dh, N);
    int ox = (N - dw) / 2, oy = (N - dh) / 2;
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            double u = (x + 0.5) / dw, v = (y + 0.5) / dh;
            out[(size_t)(oy + y) * N + (ox + x)] = img.sample(u, v, 1, 1);
        }
}

}  // namespace tt
